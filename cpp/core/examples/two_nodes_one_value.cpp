/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

/**
 * @file
 * @brief Two nodes, one value: node B owns `/sensor/temp`, node A mounts B over a link,
 *        binds its own sink to B's source, and writes and reads B's vertex by path.
 *
 * Every call is today's interface (`docs/examples/two-nodes-one-value.md` walks it):
 *
 *  1. Each node is a `graph_t` with a `fwd_router_t`. B registers the source vertex, A the
 *     sink vertex.
 *  2. `attach_link` mounts the link on each side: A reaches B under `/net/mem/b/…`, B
 *     reaches A under `/net/mem/a/…`.
 *  3. A subscribes its sink to B's source with an `originate`d append to
 *     `/net/mem/b/sensor/temp:subscribers[]`, whose return route is the sink.
 *     The producer-side spelling of the same edge is `subscribe_toward`, on B.
 *  4. A writes and reads B's vertex with `originate(WRITE)` and `originate(READ)`.
 *
 * The link is a `loopback_channel_t`, the in-process link: a frame sent on one end is
 * delivered on the other end's receive thread, as a socket link would deliver it. Swapping in
 * two `udp_transport_t` changes the two constructor lines and nothing else.
 *
 * Self-checking: every step must arrive with the exact value. Runs under ctest as
 * `example_two_nodes_one_value`.
 */

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <mutex>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/packed_path.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/loopback.hpp"
#include "libtracer/tracer.hpp"

namespace {

using namespace std::chrono_literals;
using tr::graph::fwd_op_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::net::fwd_router_t;
using tr::wire::opt_t;
using tr::wire::type_t;

/** @brief A VALUE TLV over @p text: what a vertex stores so the value can ride a link whole. */
std::vector<std::byte> value_tlv(std::string_view text) {
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, std::as_bytes(std::span(text)));
    return out;
}

/** @brief An owned view over @p bytes, ready to hand to `graph_t::write`. */
tr::view::view_t owned(std::span<const std::byte> bytes) { return *tr::view::over_bytes(bytes); }

/** @brief `SUBSCRIBER{ PATH }` naming the sink at its own node: the append's payload. */
std::vector<std::byte> subscriber_tlv(std::initializer_list<std::string_view> sink) {
    std::vector<std::byte> segs;
    for (const std::string_view s : sink) (void)tr::wire::emit_path_segment(segs, s);
    std::vector<std::byte> path;
    tr::wire::emit_tlv(path, type_t::PATH, opt_t{}, segs);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::SUBSCRIBER, opt_t{.pl = true}, path);
    return out;
}

/** @brief Values seen by a sink or a reply record, with a wait the main thread can block on. */
struct inbox_t {
    std::mutex m;
    std::condition_variable cv;
    int count = 0;
    bool refused = false;        /**< @brief A reply came back as ERROR. */
    std::vector<std::byte> last; /**< @brief The last value, or a reply's result TLV. */

    void put(std::span<const std::byte> bytes, bool error = false) {
        const std::lock_guard<std::mutex> lk(m);
        last.assign(bytes.begin(), bytes.end());
        refused = refused || error;
        ++count;
        cv.notify_all();
    }
    /** @brief Wait until @p n values have arrived with none refused. */
    bool wait_for(int n) {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, 3s, [&] { return count >= n; }) && !refused;
    }
    /** @brief @ref wait_for, and the last value equals @p want. */
    bool wait_for(int n, std::span<const std::byte> want) {
        if (!wait_for(n)) return false;
        const std::lock_guard<std::mutex> lk(m);
        return std::equal(last.begin(), last.end(), want.begin(), want.end());
    }
};

/**
 * @brief A reply record's sink. A reply is `FWD{ op, dst, src, kind, result? }`: keep whether
 *        `kind` is ERROR, and the result, one whole TLV as the vertex stores it.
 */
void on_reply(void* ctx, const tr::view::rope_t& reply) {
    auto* const inbox = static_cast<inbox_t*>(ctx);
    const tr::view::view_t flat = reply.materialize();
    const auto frame = tr::wire::tlv_node_t::over(flat.bytes());
    if (!frame) return inbox->put({}, true);
    bool error = false;
    std::span<const std::byte> result;
    int i = 0;
    for (const tr::wire::tlv_node_t child : frame->children()) {
        if (i == 3)
            error = child.payload().size() == 1 &&
                    child.payload()[0] !=
                        std::byte{std::to_underlying(tr::graph::reply_kind_t::RESULT)};
        if (i == 4) result = child.wire();
        ++i;
    }
    inbox->put(result, error);
}

void check(bool& ok, bool cond, const char* what) {
    std::printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
    ok = ok && cond;
}

}  // namespace

int main() {
    bool ok = true;

    // 1. Two nodes. The channel is declared last so it is destroyed first: its receive
    //    threads stop before the routers they deliver into are gone.
    tr::graph::graph_t node_a;
    tr::graph::graph_t node_b;
    fwd_router_t router_a(node_a);
    fwd_router_t router_b(node_b);
    tr::net::loopback_channel_t channel;

    (void)node_b.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);   // the source
    (void)node_a.register_vertex(path_t("/display/temp"), role_t::STORED_VALUE);  // the sink
    (void)node_a.register_vertex(path_t("/display/copy"), role_t::STORED_VALUE);  // second sink

    // 2. Mount the link on each side. On a socket link the two constructors change; these two
    //    lines do not. `false` means nothing was registered.
    if (!router_a.attach_link("net/mem/b", channel.a()) ||
        !router_b.attach_link("net/mem/a", channel.b())) {
        std::fprintf(stderr, "two_nodes_one_value: attach_link refused the mount\n");
        return 1;
    }

    // A's application watches its own sinks: a delivery across the link is a local write.
    inbox_t sink;
    inbox_t copy;
    auto on_sink = [&](const tr::graph::value_t& v) { sink.put(v.only().bytes()); };
    auto on_copy = [&](const tr::graph::value_t& v) { copy.put(v.only().bytes()); };
    (void)node_a.subscribe(path_t("/display/temp"), on_sink);
    (void)node_a.subscribe(path_t("/display/copy"), on_copy);

    // 3a. A binds its sink to B's source: an append to B's `:subscribers[]`, sent through the
    //     mount. The return route is the sink, so every later write at B lands there.
    std::printf("A subscribes /display/temp to B's /sensor/temp:\n");
    inbox_t acks;
    fwd_router_t::origin_t sub{&on_reply, &acks};
    const path_t sink_path("/display/temp");
    check(ok,
          router_a
              .originate(sub, fwd_op_t::WRITE, path_t("/net/mem/b/sensor/temp:subscribers[]"),
                         subscriber_tlv({"display", "temp"}), &sink_path)
              .has_value(),
          "the append was routed toward B");
    check(ok, acks.wait_for(1), "B acknowledged the subscription");

    // 3b. The same edge, made by B's own application: `subscribe_toward` names the target as
    //     a path through B's mount of A.
    std::printf("B binds its /sensor/temp to A's /display/copy:\n");
    check(ok,
          router_b.subscribe_toward(path_t("/sensor/temp"), path_t("/net/mem/a/display/copy"))
              .has_value(),
          "subscribe_toward resolved the mount and admitted the edge");

    // A write at B reaches both of A's sinks.
    std::printf("B writes /sensor/temp locally:\n");
    const auto t1 = value_tlv("21.5C");
    (void)node_b.write(path_t("/sensor/temp"), owned(t1));
    check(ok, sink.wait_for(1, t1), "A's /display/temp received 21.5C");
    check(ok, copy.wait_for(1, t1), "A's /display/copy received 21.5C");

    // 4. A writes B's vertex by path. B stores it, and its subscribers see it.
    std::printf("A writes B's /sensor/temp through the mount:\n");
    const auto t2 = value_tlv("22.0C");
    fwd_router_t::origin_t wr{&on_reply, &acks};
    check(ok,
          router_a.originate(wr, fwd_op_t::WRITE, path_t("/net/mem/b/sensor/temp"), t2).has_value(),
          "the write was routed toward B");
    check(ok, acks.wait_for(2), "B acknowledged the write");
    check(ok, sink.wait_for(2, t2), "the write came back to A's sink as a delivery");

    // ...and reads it back.
    std::printf("A reads B's /sensor/temp through the mount:\n");
    inbox_t reads;
    fwd_router_t::origin_t rd{&on_reply, &reads};
    check(ok, router_a.originate(rd, fwd_op_t::READ, path_t("/net/mem/b/sensor/temp")).has_value(),
          "the read was routed toward B");
    check(ok, reads.wait_for(1, t2), "the reply carries 22.0C");

    channel.shutdown();
    std::printf("%s\n", ok ? "two nodes, one value OK" : "two nodes, one value FAILED");
    return ok ? 0 : 1;
}
